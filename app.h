#ifndef APP_H
#define APP_H
/* The pieces of Loopah's window share this state; each piece lives in its own file. */
#include <gtk/gtk.h>
#include <glib/gstdio.h>
#include <string.h>
#include <time.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <math.h>
#include <stdio.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>
#include "engine.h"
#include "mixer.h"
#include "recorder.h"
#include "analyze.h"
#include "clipio.h"
#include "cliptable.h"
#include "sessionlog.h"
#include "minijson.h"


#define MAXDEV 32
#define DEF_OUT 30
#define DEF_IN 15
#define DEF_PRIME 30
#define DEF_TRACKS 4
#define CR_ROWS 8

typedef struct { char path[512], name[128], lane[160], note[120], base[330]; int pend_seen; double bpm, onset, t0; size_t region_frames; int beats; GtkWidget *label, *mute, *vol; } Track;
/* Every loop that was loaded as the tempo giver, so a transport run can be traced back to a clip. */
typedef struct { char path[512]; double bpm, onset; int beats; } GiverLog;
/* Peak outline of each track's loop, one column per WAVE_COL_MS, for the waveform display. */
typedef struct { float *mn, *mx; int n; } Outline;

extern DevInfo srcs[MAXDEV], snks[MAXDEV];
extern int nsrc, nsnk;
extern GtkWidget *cin, *cout, *mon_btn, *cr_btn, *play_btn, *bar, *status;
extern GtkWidget *sp_out, *sp_in, *sp_prime, *sp_sens, *sp_silence, *sp_pre, *sp_tail, *sp_tracks;
extern GtkWidget *wave_area, *gain_scale, *vol_scale;
extern ClipTable *play_table, *clips_table;
extern GtkWidget *tracks_rows, *giver_label;
extern char clips_dir[512];
extern char last_err[256];
extern char cur_input_name[256], cur_input_desc[256];
extern _Atomic int cur_gain_pct;
extern char saved_in[256], saved_out[256];
extern gboolean loading;
extern gboolean saved_monitor, want_monitor, saved_cr, want_cr;
extern Track trk[ENGINE_MAX_TRACKS];
extern double track_vol[ENGINE_MAX_TRACKS];
extern gboolean track_muted[ENGINE_MAX_TRACKS];
extern char session_file[512];
extern int64_t wall_off_us;
extern GiverLog giver_log[256];
extern unsigned giver_logged;
extern char live_name_text[128];
extern double monitor_level;
extern GtkWidget *live_name, *live_mute, *live_vol;
extern Outline outline[ENGINE_MAX_TRACKS];
extern int ntracks;

static inline int spin_i(GtkWidget *s) { return gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(s)); }
static inline gboolean is_on(GtkWidget *b) { return gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(b)); }

/* settings.c: the settings file and the device lists */
void save_settings(void);
void load_settings(void);
void refresh(void);

/* audioctl.c: input, monitor, transport, recorder and the mixer sliders */
void set_play_look(gboolean playing);
gboolean apply_audio(void);
void sync_live_mute(void);
void on_monitor_toggle(GtkToggleButton *b, gpointer u);
void on_play_toggle(GtkToggleButton *b, gpointer u);
void on_live_mute(GtkToggleButton *b, gpointer u);
void on_cr_toggle(GtkToggleButton *b, gpointer u);
void on_gain(GtkRange *r, gpointer u);
void on_volume(GtkRange *r, gpointer u);
gboolean mirror_tick(gpointer u);
void on_changed(GtkWidget *w, gpointer u);
void on_gate_changed(GtkWidget *w, gpointer u);
gboolean preview_start_cb(const char *path);
void preview_stop_cb(void);

/* session.c: the session log, restoring a session, notes for a finished clip */
void session_log_f(const char *kind, const char *fmt, ...) G_GNUC_PRINTF(2, 3);
char *jq(const char *s);
void log_engine_events(void);
void on_clip_closed(const char *path, int64_t start_us, double duration_s);
void session_begin(void);

void session_schedule_volume_log(int i);          /* a volume drag is logged once, shortly after it ends */
void session_schedule_live_log(int k);            /* 0: the live level, 1: the live name */

/* tracks.c: the tracks strip, loading clips into tracks */
void sync_outlines(void);
void track_show_label(int i);
void track_set_label(int i);
gboolean load_tempo_giver(const char *path, double bpm, int beats, double onset, gboolean quiet);
void giver_cb(const char *path, double bpm, int beats, double onset, gpointer u);
gboolean load_track_exact(int i, const char *path, double t0, size_t frames, const char *note, gboolean quiet);
void load_track_clip(int i, const char *path, gboolean quiet);
gchar *fmt_pct(GtkScale *sc, gdouble v, gpointer u);
void rebuild_tracks(void);
void on_tracks_changed(GtkWidget *w, gpointer u);
GtkWidget *build_tracks(void);

/* wave.c: the waveform display */
gboolean draw_wave(GtkWidget *w, cairo_t *cr, gpointer u);

#endif
