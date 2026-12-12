#ifndef ANALYZE_H
#define ANALYZE_H
#include <stdbool.h>

/* Information extracted from a finished clip. */
typedef struct {
    bool   ok;            /* false: too short or no usable audio (see note) */
    double duration_s;
    double bpm;           /* tempo guess, 0 if none */
    double confidence;    /* 0..1, how much to trust the tempo */
    double first_onset_s; /* where the music starts in the clip */
    double alt_bpm;       /* the other estimator's answer when they disagree, else 0 */
    double bpm_grid, bpm_pattern;   /* the two estimators' answers */
    double agree;                   /* relative gap between them (0 = identical) */
    /* diagnostics */
    double z;             /* how far the winner stands out from the other candidates, in standard deviations */
    double strength;      /* mean peak prominence at the beat's multiples */
    int    matched, possible;  /* multiples of the beat that showed up as repeats */
    double rival;         /* best unrelated rival tempo relative to the winner (1 = equal) */
    char   note[96];
} Analysis;

/* Decodes a clip and estimates its tempo. Blocking (about a second for a
 * minute of audio on a slow machine); call from a background thread. */
bool analyze_clip(const char *path, Analysis *out);

#define ANALYSIS_VERSION 2
#endif
