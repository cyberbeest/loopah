#ifndef MIXER_H
#define MIXER_H
/* Capture volume (0..100 %) of the input the sound card currently records
 * from (the element named by "PCM Capture Source", e.g. Line or Mic). */
int  mixer_input_get_pct(int card);          /* -1 on failure */
int  mixer_input_set_pct(int card, int pct); /* 0 on success */
#endif
