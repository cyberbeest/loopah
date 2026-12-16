#include "app.h"

/* shared state: declared in app.h */
DevInfo srcs[MAXDEV], snks[MAXDEV];
int nsrc, nsnk;
GtkWidget *cin, *cout, *mon_btn, *cr_btn, *play_btn, *bar, *status;
GtkWidget *sp_out, *sp_in, *sp_prime, *sp_sens, *sp_silence, *sp_pre, *sp_tail, *sp_tracks;
GtkWidget *wave_area, *gain_scale, *vol_scale;
ClipTable *play_table, *clips_table;      /* the same table module in both tabs */
GtkWidget *tracks_rows, *giver_label;
char clips_dir[512];
char last_err[256];
char cur_input_name[256], cur_input_desc[256];   /* the input that is recording (plain copies: the recorder thread reads them) */
_Atomic int cur_gain_pct = -1;                   /* its capture volume as last seen */
char saved_in[256], saved_out[256];
gboolean loading;
gboolean saved_monitor, want_monitor, saved_cr = TRUE, want_cr = TRUE;

/* ================= settings ================= */
Track trk[ENGINE_MAX_TRACKS];
double track_vol[ENGINE_MAX_TRACKS] = { [0 ... ENGINE_MAX_TRACKS - 1] = 100 };   /* the mute and volume of every track: */
gboolean track_muted[ENGINE_MAX_TRACKS];                                          /* the strip is rebuilt from these */
char session_file[512];                                                           /* the session log in use */
int64_t wall_off_us;                                                              /* unix time minus the monotonic clock */
GiverLog giver_log[256];
unsigned giver_logged;
char live_name_text[128] = "Live input";   /* the name of track 0, the live input */
double monitor_level = 100;                /* its level, in percent */
GtkWidget *live_name, *live_mute, *live_vol;
Outline outline[ENGINE_MAX_TRACKS];
int ntracks = DEF_TRACKS;
