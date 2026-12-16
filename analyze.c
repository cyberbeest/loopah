/* Tempo estimation from the repetition in a clip.
 *
 * 1. Onset curve: positive spectral flux at 62.5 frames per second.
 * 2. Autocorrelation of that curve. Music built on a pulse, or a riff played
 *    several times, shows peaks at regular multiples of its beat or pattern
 *    length, even when the playing is not exact (peaks are searched within
 *    +-3.5 %, and the tempo is refined with a weighted fit over all
 *    multiples, which averages the timing drift out).
 * 3. Two independent estimators work on that autocorrelation:
 *    A (beat grid) scores every beat length by how prominent the peaks at
 *      1x..16x are, with a mild preference for everyday tempos.
 *    B (pattern first) finds the length of the repeating riff, then decides
 *      how many beats it spans.
 * 4. Confidence rewards a clear winner, many repeats found, no unrelated
 *    rival tempo, and above all agreement between A and B. */
#include "analyze.h"
#include <opusfile.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SR 16000
#define HOP 256
#define NFFT 1024
#define FPS ((double)SR / HOP)          /* 62.5 onset frames per second */
#define MAX_SECONDS 180
#define MIN_SECONDS 5.0
#define PRIOR_BPM 100.0                 /* centre of the everyday-tempo preference */
#define PRIOR_WIDTH 1.0                 /* in octaves */

static void fft(double *re, double *im, int n) {
    for (int i = 1, j = 0; i < n; i++) {
        int bit = n >> 1;
        for (; j & bit; bit >>= 1) j ^= bit;
        j ^= bit;
        if (i < j) { double t = re[i]; re[i] = re[j]; re[j] = t; t = im[i]; im[i] = im[j]; im[j] = t; }
    }
    for (int len = 2; len <= n; len <<= 1) {
        double ang = -2 * M_PI / len, wr = cos(ang), wi = sin(ang);
        for (int i = 0; i < n; i += len) {
            double cr = 1, ci = 0;
            for (int k = 0; k < len / 2; k++) {
                int a = i + k, b = i + k + len / 2;
                double xr = re[b] * cr - im[b] * ci, xi = re[b] * ci + im[b] * cr;
                re[b] = re[a] - xr; im[b] = im[a] - xi;
                re[a] += xr; im[a] += xi;
                double nc = cr * wr - ci * wi; ci = cr * wi + ci * wr; cr = nc;
            }
        }
    }
}

/* Mono, 16 kHz, at most MAX_SECONDS. */
static float *load_mono(const char *path, int *n_out) {
    int err = 0;
    OggOpusFile *of = op_open_file(path, &err);
    if (!of) return NULL;
    size_t cap = (size_t)MAX_SECONDS * SR, n = 0;
    float *x = malloc(cap * sizeof(float));
    static float buf[5760 * 2];
    double acc = 0; int c = 0;
    while (x && n < cap) {
        int got = op_read_float_stereo(of, buf, 5760 * 2);
        if (got <= 0) break;
        for (int i = 0; i < got && n < cap; i++) {
            acc += (buf[2 * i] + buf[2 * i + 1]) * 0.5;
            if (++c == 3) { x[n++] = (float)(acc / 3); acc = 0; c = 0; }   /* 48 kHz -> 16 kHz */
        }
    }
    op_free(of);
    *n_out = (int)n;
    return x;
}

static double *onset_curve(const float *x, int n, int *nf_out) {
    int nf = 1 + (n - NFFT) / HOP;
    if (nf < 16) return NULL;
    double *env = calloc(nf, sizeof(double));
    double *re = malloc(NFFT * sizeof(double)), *im = malloc(NFFT * sizeof(double));
    double *win = malloc(NFFT * sizeof(double)), prev[NFFT / 2 + 1] = { 0 };
    for (int i = 0; i < NFFT; i++) win[i] = 0.5 - 0.5 * cos(2 * M_PI * i / (NFFT - 1));
    for (int f = 0; f < nf; f++) {
        for (int i = 0; i < NFFT; i++) { re[i] = x[f * HOP + i] * win[i]; im[i] = 0; }
        fft(re, im, NFFT);
        double flux = 0;
        for (int k = 1; k <= NFFT / 2; k++) {
            double lm = log1p(hypot(re[k], im[k]) * 20.0);
            if (f > 0 && lm > prev[k]) flux += lm - prev[k];
            prev[k] = lm;
        }
        env[f] = flux;
    }
    /* remove the slow trend (about 0.5 s moving average) */
    double *cum = malloc((nf + 1) * sizeof(double));
    cum[0] = 0;
    for (int i = 0; i < nf; i++) cum[i + 1] = cum[i] + env[i];
    for (int i = 0; i < nf; i++) {
        int lo = i - 15 < 0 ? 0 : i - 15, hi = i + 16 > nf ? nf : i + 16;
        double v = env[i] - (cum[hi] - cum[lo]) / (hi - lo);
        env[i] = v > 0 ? v : 0;
    }
    free(cum); free(re); free(im); free(win);
    *nf_out = nf;
    return env;
}

/* Normalised, unbiased autocorrelation of the onset curve for lags 0..maxlag. */
static double *autocorr(const double *env, int nf, int maxlag) {
    int P = 1;
    while (P < 2 * nf) P <<= 1;
    double *re = calloc(P, sizeof(double)), *im = calloc(P, sizeof(double));
    double mean = 0;
    for (int i = 0; i < nf; i++) mean += env[i];
    mean /= nf;
    for (int i = 0; i < nf; i++) re[i] = env[i] - mean;
    fft(re, im, P);
    for (int i = 0; i < P; i++) { re[i] = re[i] * re[i] + im[i] * im[i]; im[i] = 0; }
    fft(re, im, P);                                   /* power spectrum is real and symmetric */
    double *u = calloc(maxlag + 1, sizeof(double));
    double ac0 = re[0];
    if (ac0 > 0) for (int l = 0; l <= maxlag; l++) u[l] = re[l] / ac0 * (double)nf / (nf - l);
    free(re); free(im);
    return u;
}

/* How far the autocorrelation peaks above its surroundings within +-tol of `lag` (frames).
 * *pos receives the interpolated position of that peak. */
static double peak_rel(const double *u, int maxlag, double lag, double tol, double *pos) {
    int lo = (int)floor(lag * (1 - tol)) - 1, hi = (int)ceil(lag * (1 + tol)) + 1;
    if (lo < 2) lo = 2;
    if (hi > maxlag - 1) hi = maxlag - 1;
    if (lo >= hi) { if (pos) *pos = lag; return 0; }
    int best = lo;
    for (int i = lo; i <= hi; i++) if (u[i] > u[best]) best = i;
    double p = best;
    if (best > lo && best < hi) {
        double a = u[best - 1], b = u[best], c = u[best + 1], d = a - 2 * b + c;
        if (d < 0) p = best + 0.5 * (a - c) / d;
    }
    if (pos) *pos = p;
    int blo = (int)(lag * 0.8), bhi = (int)(lag * 1.2);        /* local baseline */
    if (blo < 2) blo = 2;
    if (bhi > maxlag) bhi = maxlag;
    double base = 0; int bn = 0;
    for (int i = blo; i <= bhi; i++) { base += u[i]; bn++; }
    base = bn ? base / bn : 0;
    double v = u[best] - base;
    return v > 0 ? v : 0;
}

static double clamp01(double v) { return v < 0 ? 0 : v > 1 ? 1 : v; }

typedef struct { double bpm, z, strength, rival; int matched, possible; bool ok; } Est;

/* ---- Estimator A: beat grid. Score every beat length B by how prominent the
 * autocorrelation is at B, 2B ... 16B; mild preference for everyday tempos. */
#define MAX_MULT 16
#define GRID_TOL 0.035

static double grid_score(const double *u, int maxlag, double B, int *M_out) {
    int M = (int)(maxlag / B);
    if (M > MAX_MULT) M = MAX_MULT;
    if (M_out) *M_out = M;
    if (M < 4) return -1;
    double s = 0;
    for (int m = 1; m <= M; m++) s += peak_rel(u, maxlag, m * B, GRID_TOL, NULL);
    return s / M;
}

static Est estimate_grid(const double *u, int maxlag) {
    Est e = { 0 };
    double bmin = 0.3 * FPS, bmax = 1.2 * FPS, step = 0.25;
    int nc = (int)((bmax - bmin) / step) + 1;
    double *raw = malloc(nc * sizeof(double)), *wt = malloc(nc * sizeof(double));
    double sum = 0, sum2 = 0; int cnt = 0, best = -1;
    for (int i = 0; i < nc; i++) {
        double B = bmin + i * step, bpm = 60.0 * FPS / B;
        raw[i] = grid_score(u, maxlag, B, NULL);
        if (raw[i] < 0) { wt[i] = -1; continue; }
        double oct = log2(bpm / PRIOR_BPM) / PRIOR_WIDTH;
        wt[i] = raw[i] * exp(-0.5 * oct * oct);
        sum += raw[i]; sum2 += raw[i] * raw[i]; cnt++;
        if (best < 0 || wt[i] > wt[best]) best = i;
    }
    if (best < 0 || cnt < 8) { free(raw); free(wt); return e; }
    double mean = sum / cnt, sd = sqrt(fmax(sum2 / cnt - mean * mean, 1e-12));
    double B = bmin + best * step;
    int M = 0, matched = 0; double strength = 0;
    for (int iter = 0; iter < 2; iter++) {              /* weighted fit over the multiples: averages drift out */
        double num = 0, den = 0; strength = 0; matched = 0;
        M = (int)(maxlag / B); if (M > MAX_MULT) M = MAX_MULT;
        for (int m = 1; m <= M; m++) {
            double pos; double s = peak_rel(u, maxlag, m * B, GRID_TOL, &pos);
            strength += s;
            if (s > 0.03) { matched++; num += m * pos * s; den += (double)m * m * s; }
        }
        strength /= M;
        if (den > 0) B = num / den;
    }
    double rival = 0;                                    /* best rival that is not a simple ratio of the winner */
    static const double rel[] = { 0.5, 2.0, 2.0 / 3, 1.5, 1.0 / 3, 3.0, 0.75, 4.0 / 3 };
    for (int i = 0; i < nc; i++) {
        if (wt[i] < 0) continue;
        double ratio = (bmin + i * step) / (bmin + best * step); int ok = fabs(ratio - 1) >= 0.08;
        for (int r = 0; r < 8; r++) if (fabs(ratio / rel[r] - 1) < 0.08) ok = 0;
        if (ok && wt[i] > rival) rival = wt[i];
    }
    e.ok = true; e.bpm = 60.0 * FPS / B; e.z = (raw[best] - mean) / sd; e.strength = strength;
    e.matched = matched; e.possible = M; e.rival = wt[best] > 0 ? rival / wt[best] : 1;
    free(raw); free(wt);
    return e;
}

/* ---- Estimator B: pattern first. Find the length of the repeating riff,
 * then decide how many beats it spans. */
#define PATTERN_TOL 0.035
#define MIN_PATTERN_S 0.45
#define SUBPATTERN_RATIO 0.75
#define TEMPO_LO 66.0
#define TEMPO_HI 152.0

static double repeat_score(const double *u, int maxlag, double T) {
    int K = (int)(maxlag / T);
    if (K > 4) K = 4;
    if (K < 2) return -1;
    double s = 0; int hit = 0;
    for (int k = 1; k <= K; k++) {
        double v = peak_rel(u, maxlag, k * T, PATTERN_TOL, NULL);
        s += v;
        if (v > 0.03) hit++;
    }
    return s / K * hit / K;
}

static Est estimate_pattern(const double *u, int maxlag) {
    Est e = { 0 };
    double tmin = MIN_PATTERN_S * FPS, tmax = maxlag / 2.0, step = 0.5;
    int nc = (int)((tmax - tmin) / step) + 1;
    if (nc < 8) return e;
    double *sc = malloc(nc * sizeof(double));
    double sum = 0, sum2 = 0; int cnt = 0, best = -1;
    for (int i = 0; i < nc; i++) {
        sc[i] = repeat_score(u, maxlag, tmin + i * step);
        if (sc[i] < 0) continue;
        sum += sc[i]; sum2 += sc[i] * sc[i]; cnt++;
        if (best < 0 || sc[i] > sc[best]) best = i;
    }
    if (best < 0) { free(sc); return e; }
    double mean = sum / cnt, sd = sqrt(fmax(sum2 / cnt - mean * mean, 1e-12));
    double T = tmin + best * step, best_score = sc[best];
    for (int pass = 0; pass < 3; pass++) {               /* a good 1/2 .. 1/8 length is the real, shorter pattern */
        int found = 0;
        for (int d = 2; d <= 8 && !found; d++) {
            double c = T / d;
            if (c < tmin) break;
            int lo = (int)floor((c * 0.97 - tmin) / step), hi = (int)ceil((c * 1.03 - tmin) / step), bi = -1;
            if (lo < 0) lo = 0;
            if (hi >= nc) hi = nc - 1;
            for (int i = lo; i <= hi; i++) if (sc[i] >= 0 && (bi < 0 || sc[i] > sc[bi])) bi = i;
            if (bi >= 0 && sc[bi] >= SUBPATTERN_RATIO * best_score) { T = tmin + bi * step; best_score = sc[bi]; found = 1; }
        }
        if (!found) break;
    }
    int K = 0, matched = 0; double strength = 0;
    for (int iter = 0; iter < 2; iter++) {
        double num = 0, den = 0; strength = 0; matched = 0;
        K = (int)(maxlag / T); if (K > 4) K = 4;
        for (int k = 1; k <= K; k++) {
            double pos; double v = peak_rel(u, maxlag, k * T, PATTERN_TOL, &pos);
            strength += v;
            if (v > 0.03) { matched++; num += k * pos * v; den += (double)k * k * v; }
        }
        strength /= K;
        if (den > 0) T = num / den;
    }
    free(sc);
    double pattern_s = T / FPS;
    static const int nb[] = { 1, 2, 3, 4, 6, 8, 12, 16 };
    static const double prior[] = { 0.5, 0.8, 0.8, 1.0, 0.8, 0.9, 0.6, 0.7 };
    double hs[8]; int hb = -1;
    for (int i = 0; i < 8; i++) {
        hs[i] = -1;
        double bpm = 60.0 * nb[i] / pattern_s;
        if (bpm < 55 || bpm > 200) continue;
        double g = 0; int gc = 0;
        for (int j = 1; j < nb[i]; j++) {
            double lag = T * j / nb[i];
            if (lag < 3) continue;
            g += peak_rel(u, maxlag, lag, 0.05, NULL); gc++;
        }
        g = gc ? g / gc : strength;
        double outside = bpm < TEMPO_LO ? log2(TEMPO_LO / bpm) : bpm > TEMPO_HI ? log2(bpm / TEMPO_HI) : 0;
        double tw = exp(-0.5 * (outside / 0.06) * (outside / 0.06));
        hs[i] = prior[i] * tw * (0.03 + g);
        if (hb < 0 || hs[i] > hs[hb]) hb = i;
    }
    if (hb < 0) return e;
    double second = 0;
    for (int i = 0; i < 8; i++) {
        if (i == hb || hs[i] < 0) continue;
        double r = (double)nb[i] / nb[hb];
        if (fabs(r - 2) < 0.01 || fabs(r - 0.5) < 0.01) continue;
        if (hs[i] > second) second = hs[i];
    }
    e.ok = true; e.bpm = 60.0 * nb[hb] / pattern_s; e.z = (best_score - mean) / sd; e.strength = strength;
    e.matched = matched; e.possible = K; e.rival = hs[hb] > 0 ? second / hs[hb] : 1;
    return e;
}

/* Two independent estimates; when they agree the tempo is much more believable. */
static double ratio_gap(double a, double b) {            /* 0 = identical, tolerant of 3 % drift */
    double r = a / b;
    return fabs(r - 1);
}

bool analyze_clip(const char *path, Analysis *o) {
    memset(o, 0, sizeof *o);
    int n = 0;
    float *x = load_mono(path, &n);
    if (!x) { snprintf(o->note, sizeof o->note, "cannot decode"); return false; }
    o->duration_s = (double)n / SR;
    if (o->duration_s < MIN_SECONDS) { snprintf(o->note, sizeof o->note, "too short"); free(x); return false; }
    int nf = 0;
    double *env = onset_curve(x, n, &nf);
    free(x);
    if (!env) { snprintf(o->note, sizeof o->note, "too short"); return false; }
    {   /* where the music starts: the first strong onset, a little earlier to keep slow attacks */
        double emax = 0;
        for (int i = 0; i < nf; i++) if (env[i] > emax) emax = env[i];
        for (int i = 0; i < nf; i++)
            if (env[i] > 0.2 * emax) {
                double t = ((double)i * HOP + NFFT / 2) / SR - 0.03;
                o->first_onset_s = t < 0 ? 0 : t;
                break;
            }
    }
    int maxlag = (int)(0.6 * nf);
    double *u = autocorr(env, nf, maxlag);
    free(env);

    Est a = estimate_grid(u, maxlag), b = estimate_pattern(u, maxlag);
    free(u);
    if (!a.ok && !b.ok) { snprintf(o->note, sizeof o->note, "no tempo found"); return false; }
    o->bpm_grid = a.ok ? a.bpm : 0;
    o->bpm_pattern = b.ok ? b.bpm : 0;
    const Est *main_est = a.ok ? &a : &b;
    o->bpm = main_est->bpm;
    o->z = main_est->z; o->strength = main_est->strength;
    o->matched = main_est->matched; o->possible = main_est->possible; o->rival = main_est->rival;
    o->agree = (a.ok && b.ok) ? ratio_gap(a.bpm, b.bpm) : 1.0;

    /* Confidence. Measured on synthetic riffs of known tempo: when both estimators agree the answer is
     * right about two times in three; when they differ by exactly 2:1 estimator A is usually right; any
     * other disagreement is closer to a coin flip. A clear winner (z) is needed for the full value. */
    double zf = clamp01((o->z - 0.8) / 1.4);            /* a clear winner among all candidates; noise-like clips have z below 1 */
    double hi = fmax(a.bpm, b.bpm), lo = fmin(a.bpm, b.bpm);
    int octave = a.ok && b.ok && lo > 0 && fabs(hi / lo - 2.0) < 0.1;
    double base;
    if (!(a.ok && b.ok)) base = 0.3;
    else if (o->agree < 0.06) base = 0.72;
    else if (octave) base = 0.62;
    else base = 0.30;
    o->confidence = base * (0.4 + 0.6 * zf);
    o->alt_bpm = (a.ok && b.ok && o->agree >= 0.06) ? b.bpm : 0;
    o->ok = true;
    return true;
}
