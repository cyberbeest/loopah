#ifndef CLIPTABLE_H
#define CLIPTABLE_H
#include <gtk/gtk.h>
#include "clipstore.h"

/* A table of the recorded clips with a detail pane. The Play tab's sidebar and the
 * Clips tab both use it, so they behave the same: hold the play cell to preview a
 * clip, select one to name it and to get a tempo guess (analysed on demand). Only
 * the "use as tempo giver" button, and what it triggers, is optional. */

/* Clip notes and lengths: see clipstore.h. */

void cliptable_set_dir(const char *dir);                 /* the folder with the clips (also given to the clip store) */

/* Preview is done by the application: start plays a clip from its start (FALSE on
 * failure), stop ends it. Shared by all tables. */
void cliptable_set_preview(gboolean (*start)(const char *path), void (*stop)(void));

typedef struct {
    gboolean compact;       /* narrow layout (time, length, tempo) for a sidebar */
    int max_rows;           /* 0 = show every clip */
    int refresh_ticks;      /* while recording, refresh every N calls of cliptable_tick (the clip being recorded grows) */
    void (*use_as_giver)(const char *path, double bpm, int beats, double onset, gpointer user);
    gpointer user;          /* NULL use_as_giver: no tempo giver button */
} ClipTableConfig;

typedef struct ClipTable ClipTable;
ClipTable *cliptable_new(const ClipTableConfig *cfg);
GtkWidget *cliptable_widget(ClipTable *t);               /* list and detail pane */
void cliptable_tick(ClipTable *t);                       /* call regularly (every 33 ms) */
void cliptable_refresh(ClipTable *t);
const char *cliptable_selected(ClipTable *t);            /* path of the selected clip, "" if none */
/* Tempo settings of the selected clip as shown in its detail pane. FALSE if none selected. */
gboolean cliptable_selected_tempo(ClipTable *t, double *bpm, int *beats, double *onset);
#endif
