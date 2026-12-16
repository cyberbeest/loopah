#ifndef SESSIONLOG_H
#define SESSIONLOG_H
#include <stdint.h>
#include <glib.h>

/* The session log: one JSON object per line, appended as things happen. Every playback action
 * (load, mute, volume, play, stop ...) is written together with the complete new state, so the
 * session can be played back from the log and the clip files alone, and continued after a
 * restart by taking the state of the last line. Format: see SESSION-LOG.md. */

gboolean sessionlog_open(const char *path);         /* appends to an existing log; creates folders */
void sessionlog_close(void);
const char *sessionlog_path(void);

/* kind: what happened. detail_json and state_json are complete JSON objects (or NULL).
 * unix_us/mono_us: when it happened (0 = now). Thread-safe. */
void sessionlog_write(const char *kind, const char *detail_json, const char *state_json, int64_t unix_us, int64_t mono_us);

/* The last line of a log that carries a state, or NULL. g_free() the result. */
char *sessionlog_last_state_line(const char *path);

/* JSON helpers for building lines. */
void json_escape_to(GString *out, const char *s);   /* appends s as a quoted JSON string */
int64_t sessionlog_unix_now_us(void);
#endif
