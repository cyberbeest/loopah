/* The session log and its JSON reader: lines are written, numbering continues after a reopen,
 * the last state is found again, and awkward text survives. */
#include "../sessionlog.h"
#include "../minijson.h"
#include "test.h"
#include <stdlib.h>
#include <string.h>
#include <glib/gstdio.h>

int main(void) {
    char *dir = g_dir_make_tmp("loopah-test-XXXXXX", NULL);
    char *path = g_build_filename(dir, "sessions", "s.jsonl", NULL);     /* the folder does not exist yet */
    CHECK(sessionlog_open(path));
    GString *st = g_string_new("{\"tracks\":[{\"n\":1,\"clip\":");
    json_escape_to(st, "odd \"name\"\\ \xc3\xa4\n.opus");
    g_string_append(st, ",\"bpm\":139.5,\"muted\":true},{\"n\":2,\"muted\":false}],\"playing\":false}");
    sessionlog_write("mute", "{\"track\":1}", st->str, 0, 0);
    sessionlog_write("session_stop", NULL, NULL, 0, 0);                   /* a line without a state */
    sessionlog_close();
    CHECK(sessionlog_open(path));                                         /* reopened: numbering goes on */
    sessionlog_write("load", "{}", "{\"tracks\":[],\"playing\":true}", 0, 0);
    sessionlog_close();

    char *line = sessionlog_last_state_line(path);
    CHECK(line != NULL);
    JVal *v = json_parse(line);
    CHECK(v != NULL);
    CHECK(json_num(json_get(v, "seq"), -1) == 3);
    CHECK(strcmp(json_str(json_get(v, "kind"), ""), "load") == 0);
    CHECK(json_bool(json_get(json_get(v, "state"), "playing"), 0) == 1);
    json_free(v); g_free(line);

    char *all = NULL; g_file_get_contents(path, &all, NULL, NULL);
    char **lines = g_strsplit(all, "\n", -1);
    JVal *first = json_parse(lines[0]);
    JVal *tr = json_get(json_get(first, "state"), "tracks");
    CHECK(json_len(tr) == 2);
    CHECK(strcmp(json_str(json_get(json_at(tr, 0), "clip"), ""), "odd \"name\"\\ \xc3\xa4\n.opus") == 0);
    CHECK(json_num(json_get(json_at(tr, 0), "bpm"), 0) == 139.5);
    CHECK(json_bool(json_get(json_at(tr, 0), "muted"), 0) == 1 && json_bool(json_get(json_at(tr, 1), "muted"), 1) == 0);
    json_free(first); g_strfreev(lines); g_free(all);

    CHECK(json_parse("{\"a\":") == NULL);                                 /* damaged input is rejected */
    CHECK(json_parse("{\"a\":1} extra") == NULL);
    CHECK(sessionlog_last_state_line("/nonexistent/loopah.jsonl") == NULL);

    g_remove(path); char *sub = g_path_get_dirname(path); g_rmdir(sub); g_rmdir(dir);
    g_free(sub); g_free(path); g_free(dir); g_string_free(st, TRUE);
    TEST_DONE("session log");
}
